"""Configuração do servidor, validação de segredos e sincronização SQLite."""

from __future__ import annotations

import json
import time
from pathlib import Path
from typing import Any

from pydantic import BaseModel, Field
from pydantic_settings import BaseSettings, SettingsConfigDict

from .db import Database


class ServerSettings(BaseSettings):
    """Configurações carregadas exclusivamente de variáveis de ambiente / .env."""

    model_config = SettingsConfigDict(env_file=".env", extra="ignore")

    host: str = "0.0.0.0"
    port: int = 8080

    # Obrigatórios: sem valores padrão inseguros
    device_auth_token: str = ""
    admin_username: str = ""
    admin_password: str = ""

    llm_base_url: str = "http://localhost:4000/v1"
    llm_api_key: str = ""
    llm_model: str = "gpt-4o-mini"

    stt_base_url: str = "http://localhost:8001/v1"
    stt_api_key: str = ""
    stt_model: str = "whisper-1"

    tts_base_url: str = "http://localhost:8002/v1"
    tts_api_key: str = ""
    tts_model: str = "tts-1"
    tts_voice: str = "alloy"

    data_dir: str = "./data"

    def validate_security(self) -> None:
        """Falha imediatamente se segredos obrigatórios não estiverem configurados."""
        errors: list[str] = []
        if len(self.device_auth_token.strip()) < 24:
            errors.append("DEVICE_AUTH_TOKEN deve ter pelo menos 24 caracteres")
        if not self.admin_username.strip():
            errors.append("ADMIN_USERNAME não pode estar vazio")
        if len(self.admin_password) < 12:
            errors.append("ADMIN_PASSWORD deve ter pelo menos 12 caracteres")
        if errors:
            raise RuntimeError(
                "Configuração de segurança inválida nas variáveis de ambiente: "
                + "; ".join(errors)
            )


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
    """Armazena e sincroniza a configuração no SQLite por versão/timestamp."""

    def __init__(self, settings: ServerSettings, db: Database) -> None:
        self._settings = settings
        self._db = db
        self._legacy_file = Path(settings.data_dir) / "device_config.json"
        self._config = self._load_or_init()

    def _load_or_init(self) -> DeviceSyncedConfig:
        row = self._db.get_config("default")
        if row is not None:
            return DeviceSyncedConfig.model_validate(row)

        if self._legacy_file.exists():
            data = json.loads(self._legacy_file.read_text(encoding="utf-8"))
            cfg = DeviceSyncedConfig.model_validate(data)
            self._db.save_config(cfg.model_dump(), "default")
            return cfg

        cfg = DeviceSyncedConfig(
            llm_base_url=self._settings.llm_base_url,
            llm_api_key=self._settings.llm_api_key,
            llm_model=self._settings.llm_model,
            tts_voice=self._settings.tts_voice,
        )
        self._db.save_config(cfg.model_dump(), "default")
        return cfg

    def get(self) -> DeviceSyncedConfig:
        """Retorna a configuração atual completa (uso interno / sync com placa)."""
        return self._config

    def get_redacted(self) -> dict[str, Any]:
        """Retorna a configuração mascarando chaves secretas para respostas HTTP/MCP."""
        data = self._config.model_dump()
        has_key = bool(data.get("llm_api_key"))
        data["llm_api_key"] = "***" if has_key else ""
        data["has_llm_api_key"] = has_key
        return data

    def update(self, patch: dict[str, Any], source: str = "vps") -> DeviceSyncedConfig:
        """Atualiza campos da configuração no SQLite e incrementa versão/timestamp."""
        current = self._config.model_dump()
        for key, value in patch.items():
            if key in current and key not in ("version", "updated_at"):
                if key == "llm_api_key" and value == "***":
                    continue
                current[key] = value
        current["version"] = self._config.version + 1
        current["updated_at"] = int(time.time())
        self._config = DeviceSyncedConfig.model_validate(current)
        self._db.save_config(self._config.model_dump(), "default")
        return self._config

    def merge_from_device(self, device_cfg: dict[str, Any]) -> tuple[str, DeviceSyncedConfig]:
        """Resolve sincronização last-write-wins entre ESP e VPS."""
        dev_updated = int(device_cfg.get("updated_at", 0) or 0)
        dev_version = int(device_cfg.get("version", 0) or 0)

        if dev_updated > self._config.updated_at or (
            dev_updated == self._config.updated_at and dev_version > self._config.version
        ):
            merged = self._config.model_dump()
            for key, value in device_cfg.items():
                if key in merged and value not in (None, ""):
                    if key == "llm_api_key" and value == "***":
                        continue
                    merged[key] = value
            merged["version"] = max(self._config.version + 1, dev_version)
            merged["updated_at"] = dev_updated
            self._config = DeviceSyncedConfig.model_validate(merged)
            self._db.save_config(self._config.model_dump(), "default")
            return "accepted_from_device", self._config

        if self._config.updated_at > dev_updated or self._config.version > dev_version:
            return "push_to_device", self._config

        return "in_sync", self._config
