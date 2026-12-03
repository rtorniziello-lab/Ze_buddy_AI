"""Persistência SQLite (WAL) para dispositivos, configs, histórico, memórias e logs MCP."""

from __future__ import annotations

import json
import sqlite3
import threading
import time
from pathlib import Path
from typing import Any


class Database:
    """Camada de persistência thread-safe em SQLite."""

    def __init__(self, data_dir: str) -> None:
        self._dir = Path(data_dir)
        self._dir.mkdir(parents=True, exist_ok=True)
        self._db_path = self._dir / "ze_buddy.db"
        self._lock = threading.Lock()
        self._init_schema()

    def _connect(self) -> sqlite3.Connection:
        conn = sqlite3.connect(self._db_path, check_same_thread=False, timeout=15.0)
        conn.row_factory = sqlite3.Row
        conn.execute("PRAGMA journal_mode=WAL;")
        conn.execute("PRAGMA synchronous=NORMAL;")
        conn.execute("PRAGMA foreign_keys=ON;")
        return conn

    def _init_schema(self) -> None:
        with self._lock, self._connect() as conn:
            conn.executescript(
                """
                CREATE TABLE IF NOT EXISTS devices (
                    device_id TEXT PRIMARY KEY,
                    firmware_version TEXT NOT NULL DEFAULT '',
                    tools_json TEXT NOT NULL DEFAULT '[]',
                    last_seen INTEGER NOT NULL,
                    created_at INTEGER NOT NULL
                );

                CREATE TABLE IF NOT EXISTS device_configs (
                    device_id TEXT PRIMARY KEY,
                    version INTEGER NOT NULL,
                    updated_at INTEGER NOT NULL,
                    config_json TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS messages (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    device_id TEXT NOT NULL,
                    role TEXT NOT NULL,
                    content TEXT NOT NULL,
                    source TEXT NOT NULL DEFAULT 'voice',
                    created_at INTEGER NOT NULL
                );

                CREATE TABLE IF NOT EXISTS memories (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    device_id TEXT NOT NULL,
                    key TEXT NOT NULL,
                    value TEXT NOT NULL,
                    updated_at INTEGER NOT NULL,
                    UNIQUE(device_id, key)
                );

                CREATE TABLE IF NOT EXISTS mcp_logs (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    device_id TEXT NOT NULL,
                    direction TEXT NOT NULL,
                    method TEXT NOT NULL,
                    tool_name TEXT NOT NULL DEFAULT '',
                    status TEXT NOT NULL,
                    created_at INTEGER NOT NULL
                );

                CREATE TABLE IF NOT EXISTS agents (
                    id TEXT PRIMARY KEY,
                    name TEXT NOT NULL,
                    language TEXT NOT NULL DEFAULT 'pt-BR',
                    voice_provider TEXT NOT NULL DEFAULT 'edge',
                    voice_id TEXT NOT NULL DEFAULT 'pt-BR-AntonioNeural',
                    role_prompt TEXT NOT NULL,
                    llm_provider TEXT NOT NULL DEFAULT 'openai_compatible',
                    llm_base_url TEXT NOT NULL DEFAULT '',
                    llm_model TEXT NOT NULL DEFAULT '',
                    wake_word_enabled INTEGER NOT NULL DEFAULT 1,
                    updated_at INTEGER NOT NULL
                );

                CREATE TABLE IF NOT EXISTS pairing_codes (
                    code TEXT PRIMARY KEY,
                    device_id TEXT NOT NULL,
                    agent_id TEXT NOT NULL DEFAULT 'jarvis',
                    token TEXT NOT NULL DEFAULT '',
                    status TEXT NOT NULL DEFAULT 'pending',
                    expires_at INTEGER NOT NULL
                );

                CREATE TABLE IF NOT EXISTS paired_devices (
                    device_id TEXT PRIMARY KEY,
                    token_hash TEXT NOT NULL,
                    agent_id TEXT NOT NULL DEFAULT 'jarvis',
                    created_at INTEGER NOT NULL
                );
                """
            )

    def upsert_device(self, device_id: str, firmware_version: str, tools: list[dict[str, Any]]) -> None:
        now = int(time.time())
        with self._lock, self._connect() as conn:
            conn.execute(
                """
                INSERT INTO devices (device_id, firmware_version, tools_json, last_seen, created_at)
                VALUES (?, ?, ?, ?, ?)
                ON CONFLICT(device_id) DO UPDATE SET
                    firmware_version = excluded.firmware_version,
                    tools_json = excluded.tools_json,
                    last_seen = excluded.last_seen
                """,
                (device_id, firmware_version, json.dumps(tools, ensure_ascii=False), now, now),
            )

    def get_config(self, device_id: str = "default") -> dict[str, Any] | None:
        with self._lock, self._connect() as conn:
            row = conn.execute(
                "SELECT config_json FROM device_configs WHERE device_id = ?",
                (device_id,),
            ).fetchone()
            return json.loads(row["config_json"]) if row else None

    def save_config(self, config: dict[str, Any], device_id: str = "default") -> None:
        with self._lock, self._connect() as conn:
            conn.execute(
                """
                INSERT INTO device_configs (device_id, version, updated_at, config_json)
                VALUES (?, ?, ?, ?)
                ON CONFLICT(device_id) DO UPDATE SET
                    version = excluded.version,
                    updated_at = excluded.updated_at,
                    config_json = excluded.config_json
                """,
                (
                    device_id,
                    int(config.get("version", 1)),
                    int(config.get("updated_at", int(time.time()))),
                    json.dumps(config, ensure_ascii=False),
                ),
            )

    def add_message(self, device_id: str, role: str, content: str, source: str = "voice") -> None:
        with self._lock, self._connect() as conn:
            conn.execute(
                "INSERT INTO messages (device_id, role, content, source, created_at) VALUES (?, ?, ?, ?, ?)",
                (device_id, role, content, source, int(time.time())),
            )

    def list_messages(self, device_id: str, limit: int = 50) -> list[dict[str, Any]]:
        with self._lock, self._connect() as conn:
            rows = conn.execute(
                "SELECT role, content, source, created_at FROM messages WHERE device_id = ? ORDER BY id DESC LIMIT ?",
                (device_id, limit),
            ).fetchall()
            return [dict(r) for r in reversed(rows)]

    def upsert_memory(self, device_id: str, key: str, value: str) -> None:
        with self._lock, self._connect() as conn:
            conn.execute(
                """
                INSERT INTO memories (device_id, key, value, updated_at)
                VALUES (?, ?, ?, ?)
                ON CONFLICT(device_id, key) DO UPDATE SET
                    value = excluded.value,
                    updated_at = excluded.updated_at
                """,
                (device_id, key, value, int(time.time())),
            )

    def list_memories(self, device_id: str) -> list[dict[str, Any]]:
        with self._lock, self._connect() as conn:
            rows = conn.execute(
                "SELECT key, value, updated_at FROM memories WHERE device_id = ? ORDER BY updated_at DESC",
                (device_id,),
            ).fetchall()
            return [dict(r) for r in rows]

    def log_mcp(self, device_id: str, direction: str, method: str, tool_name: str, status: str) -> None:
        with self._lock, self._connect() as conn:
            conn.execute(
                "INSERT INTO mcp_logs (device_id, direction, method, tool_name, status, created_at) VALUES (?, ?, ?, ?, ?, ?)",
                (device_id, direction, method, tool_name, status, int(time.time())),
            )

    def list_mcp_logs(self, limit: int = 100) -> list[dict[str, Any]]:
        with self._lock, self._connect() as conn:
            rows = conn.execute(
                "SELECT device_id, direction, method, tool_name, status, created_at FROM mcp_logs ORDER BY id DESC LIMIT ?",
                (limit,),
            ).fetchall()
            return [dict(r) for r in rows]

    def list_agents(self) -> list[dict[str, Any]]:
        with self._lock, self._connect() as conn:
            rows = conn.execute("SELECT * FROM agents ORDER BY updated_at DESC").fetchall()
            return [dict(r) for r in rows]

    def upsert_agent(self, agent: dict[str, Any]) -> None:
        with self._lock, self._connect() as conn:
            conn.execute(
                """
                INSERT INTO agents (id, name, language, voice_provider, voice_id, role_prompt, llm_provider, llm_base_url, llm_model, wake_word_enabled, updated_at)
                VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                ON CONFLICT(id) DO UPDATE SET
                    name = excluded.name,
                    language = excluded.language,
                    voice_provider = excluded.voice_provider,
                    voice_id = excluded.voice_id,
                    role_prompt = excluded.role_prompt,
                    llm_provider = excluded.llm_provider,
                    llm_base_url = excluded.llm_base_url,
                    llm_model = excluded.llm_model,
                    wake_word_enabled = excluded.wake_word_enabled,
                    updated_at = excluded.updated_at
                """,
                (
                    agent["id"],
                    agent["name"],
                    agent.get("language", "pt-BR"),
                    agent.get("voice_provider", "edge"),
                    agent.get("voice_id", "pt-BR-AntonioNeural"),
                    agent.get("role_prompt", ""),
                    agent.get("llm_provider", "openai_compatible"),
                    agent.get("llm_base_url", ""),
                    agent.get("llm_model", ""),
                    1 if agent.get("wake_word_enabled", True) else 0,
                    int(time.time()),
                ),
            )

    def delete_agent(self, agent_id: str) -> None:
        with self._lock, self._connect() as conn:
            conn.execute("DELETE FROM agents WHERE id = ?", (agent_id,))

    def create_pairing_code(self, code: str, device_id: str, expires_at: int) -> None:
        with self._lock, self._connect() as conn:
            conn.execute("DELETE FROM pairing_codes WHERE expires_at < ? OR device_id = ?", (int(time.time()), device_id))
            conn.execute(
                "INSERT INTO pairing_codes (code, device_id, status, expires_at) VALUES (?, ?, 'pending', ?)",
                (code, device_id, expires_at),
            )

    def confirm_pairing_code(self, code: str, agent_id: str, token: str, token_hash: str) -> str | None:
        now = int(time.time())
        with self._lock, self._connect() as conn:
            row = conn.execute(
                "SELECT device_id, expires_at FROM pairing_codes WHERE code = ? AND status = 'pending'",
                (code,),
            ).fetchone()
            if not row or int(row["expires_at"]) < now:
                return None
            device_id = row["device_id"]
            conn.execute(
                "UPDATE pairing_codes SET status = 'paired', agent_id = ?, token = ? WHERE code = ?",
                (agent_id, token, code),
            )
            conn.execute(
                """
                INSERT INTO paired_devices (device_id, token_hash, agent_id, created_at)
                VALUES (?, ?, ?, ?)
                ON CONFLICT(device_id) DO UPDATE SET
                    token_hash = excluded.token_hash,
                    agent_id = excluded.agent_id
                """,
                (device_id, token_hash, agent_id, now),
            )
            return device_id

    def consume_paired_token(self, code: str, device_id: str) -> dict[str, Any] | None:
        now = int(time.time())
        with self._lock, self._connect() as conn:
            row = conn.execute(
                "SELECT status, token, agent_id, expires_at FROM pairing_codes WHERE code = ? AND device_id = ?",
                (code, device_id),
            ).fetchone()
            if not row or int(row["expires_at"]) < now:
                return None
            if row["status"] == "paired" and row["token"]:
                token = row["token"]
                agent_id = row["agent_id"]
                conn.execute("DELETE FROM pairing_codes WHERE code = ?", (code,))
                return {"status": "paired", "token": token, "agent_id": agent_id}
            return {"status": row["status"]}

    def verify_paired_device_token(self, device_id: str, token_hash: str) -> bool:
        with self._lock, self._connect() as conn:
            row = conn.execute(
                "SELECT token_hash FROM paired_devices WHERE device_id = ?",
                (device_id,),
            ).fetchone()
            return bool(row and row["token_hash"] == token_hash)

    def list_paired_devices(self) -> list[dict[str, Any]]:
        with self._lock, self._connect() as conn:
            rows = conn.execute(
                "SELECT device_id, agent_id, created_at FROM paired_devices ORDER BY created_at DESC"
            ).fetchall()
        return [dict(r) for r in rows]
