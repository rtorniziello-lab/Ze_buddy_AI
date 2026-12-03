"""Aplicação FastAPI: WebSocket bridge, MCP HTTP, SQLite e autenticação por env vars."""

from __future__ import annotations

import hmac
import logging
from typing import Any

from fastapi import (
    Body,
    Depends,
    FastAPI,
    Header,
    HTTPException,
    Query,
    WebSocket,
    WebSocketDisconnect,
)
from fastapi.security import HTTPBasic, HTTPBasicCredentials

from .config import ConfigStore, ServerSettings
from .db import Database
from .device_hub import DeviceHub
from .mcp_router import MCPRouter

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(name)s: %(message)s")

settings = ServerSettings()
settings.validate_security()

db = Database(settings.data_dir)
config_store = ConfigStore(settings, db)
hub = DeviceHub(settings, config_store, db)
mcp_router = MCPRouter(hub, config_store, db)

app = FastAPI(title="ESP-Mosaico VPS Bridge & MCP Server", version="1.1.0")
basic_auth = HTTPBasic(auto_error=False)


def _token_matches(candidate: str | None) -> bool:
    if not candidate:
        return False
    return hmac.compare_digest(candidate.encode("utf-8"), settings.device_auth_token.encode("utf-8"))


def require_bearer(authorization: str | None = Header(default=None)) -> None:
    """Valida token Bearer com comparação em tempo constante."""
    if not authorization or not authorization.startswith("Bearer "):
        raise HTTPException(status_code=401, detail="Unauthorized")
    token = authorization[len("Bearer ") :].strip()
    if not _token_matches(token):
        raise HTTPException(status_code=401, detail="Unauthorized")


def require_admin_or_bearer(
    authorization: str | None = Header(default=None),
    credentials: HTTPBasicCredentials | None = Depends(basic_auth),
) -> None:
    """Aceita HTTP Basic (ADMIN_USERNAME/ADMIN_PASSWORD) ou Bearer DEVICE_AUTH_TOKEN."""
    if authorization and authorization.startswith("Bearer "):
        token = authorization[len("Bearer ") :].strip()
        if _token_matches(token):
            return
    if credentials is not None:
        user_ok = hmac.compare_digest(
            credentials.username.encode("utf-8"), settings.admin_username.encode("utf-8")
        )
        pass_ok = hmac.compare_digest(
            credentials.password.encode("utf-8"), settings.admin_password.encode("utf-8")
        )
        if user_ok and pass_ok:
            return
    raise HTTPException(
        status_code=401,
        detail="Unauthorized",
        headers={"WWW-Authenticate": "Basic"},
    )


@app.get("/health")
async def health() -> dict[str, Any]:
    """Health check básico (sem expor dados sensíveis)."""
    return {"status": "ok"}


@app.get("/api/devices", dependencies=[Depends(require_admin_or_bearer)])
async def list_devices() -> dict[str, Any]:
    """Lista placas ESP-Mosaico conectadas."""
    return {"devices": hub.list_devices()}


@app.get("/api/config", dependencies=[Depends(require_admin_or_bearer)])
async def get_config() -> dict[str, Any]:
    """Retorna configuração sincronizada atual com chaves secretas mascaradas."""
    return config_store.get_redacted()


@app.put("/api/config", dependencies=[Depends(require_admin_or_bearer)])
async def update_config(patch: dict[str, Any] = Body(...)) -> dict[str, Any]:
    """Atualiza configuração no SQLite e envia para todas as placas conectadas."""
    config_store.update(patch, source="vps")
    pushed_to = await hub.broadcast_config()
    return {"config": config_store.get_redacted(), "pushed_to_devices": pushed_to}


@app.get("/api/history", dependencies=[Depends(require_admin_or_bearer)])
async def get_history(
    device_id: str = Query(default="esp-mosaico-1"),
    limit: int = Query(default=50, ge=1, le=200),
) -> dict[str, Any]:
    """Retorna histórico de conversas persistido no SQLite."""
    return {"device_id": device_id, "messages": db.list_messages(device_id, limit=limit)}


@app.get("/api/memories", dependencies=[Depends(require_admin_or_bearer)])
async def get_memories(device_id: str = Query(default="esp-mosaico-1")) -> dict[str, Any]:
    """Retorna memórias persistidas no SQLite."""
    return {"device_id": device_id, "memories": db.list_memories(device_id)}


@app.get("/api/logs", dependencies=[Depends(require_admin_or_bearer)])
async def get_mcp_logs(limit: int = Query(default=100, ge=1, le=500)) -> dict[str, Any]:
    """Retorna trilha de auditoria das chamadas MCP."""
    return {"logs": db.list_mcp_logs(limit=limit)}


@app.post("/mcp", dependencies=[Depends(require_bearer)])
async def mcp_http_endpoint(
    payload: dict[str, Any] = Body(...),
    device_id: str | None = Query(default=None),
) -> dict[str, Any]:
    """Endpoint MCP JSON-RPC 2.0 para a IA na VPS listar/chamar tools da ESP-Mosaico."""
    return await mcp_router.handle_external_mcp(payload, device_id=device_id)


@app.websocket("/ws/device")
async def ws_device_endpoint(
    websocket: WebSocket,
    device_id: str = Query(default="esp-mosaico-1"),
) -> None:
    """Canal WebSocket persistente iniciado pela placa (autenticação via header Authorization)."""
    auth_header = websocket.headers.get("authorization", "")
    token = auth_header[len("Bearer ") :].strip() if auth_header.startswith("Bearer ") else ""
    if not _token_matches(token):
        await websocket.close(code=4401, reason="Unauthorized")
        return

    await websocket.accept()
    dev = await hub.register(device_id, websocket)
    try:
        while True:
            message = await websocket.receive()
            if "text" in message and message["text"] is not None:
                await hub.handle_message(dev, message["text"], mcp_router)
            elif "bytes" in message and message["bytes"] is not None:
                dev.audio_buffer.extend(message["bytes"])
    except WebSocketDisconnect:
        pass
    finally:
        hub.unregister(device_id, websocket)
