"""Aplicação FastAPI: WebSocket bridge, MCP HTTP, Config Sync API."""

from __future__ import annotations

import logging
from typing import Any

from fastapi import Body, Depends, FastAPI, Header, HTTPException, Query, WebSocket, WebSocketDisconnect

from .config import ConfigStore, ServerSettings
from .device_hub import DeviceHub
from .mcp_router import MCPRouter

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(name)s: %(message)s")

settings = ServerSettings()
config_store = ConfigStore(settings)
hub = DeviceHub(settings, config_store)
mcp_router = MCPRouter(hub, config_store)

app = FastAPI(title="ESP-Mosaico VPS Bridge & MCP Server", version="1.0.0")


def require_bearer(authorization: str | None = Header(default=None)) -> None:
    """Valida token Bearer para rotas HTTP administrativas e MCP."""
    expected = f"Bearer {settings.device_auth_token}"
    if authorization != expected:
        raise HTTPException(status_code=401, detail="Unauthorized")


@app.get("/health")
async def health() -> dict[str, Any]:
    """Health check básico."""
    return {"status": "ok", "devices_online": len(hub.list_devices())}


@app.get("/api/devices", dependencies=[Depends(require_bearer)])
async def list_devices() -> dict[str, Any]:
    """Lista placas ESP-Mosaico conectadas."""
    return {"devices": hub.list_devices()}


@app.get("/api/config", dependencies=[Depends(require_bearer)])
async def get_config() -> dict[str, Any]:
    """Retorna configuração sincronizada atual."""
    return config_store.get().model_dump()


@app.put("/api/config", dependencies=[Depends(require_bearer)])
async def update_config(patch: dict[str, Any] = Body(...)) -> dict[str, Any]:
    """Atualiza configuração na VPS e envia para todas as placas conectadas."""
    updated = config_store.update(patch, source="vps")
    pushed_to = await hub.broadcast_config()
    return {"config": updated.model_dump(), "pushed_to_devices": pushed_to}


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
    token: str | None = Query(default=None),
) -> None:
    """Canal WebSocket persistente iniciado pela placa ESP-Mosaico."""
    auth_header = websocket.headers.get("authorization")
    valid_token = token == settings.device_auth_token or auth_header == f"Bearer {settings.device_auth_token}"
    if not valid_token:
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
