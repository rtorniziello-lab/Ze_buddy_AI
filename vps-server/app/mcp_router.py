"""Roteador MCP (JSON-RPC 2.0) entre IA/VPS, servidores MCP upstream e ESP-Mosaico."""

from __future__ import annotations

import datetime as dt
from typing import Any

import httpx

from .config import ConfigStore
from .device_hub import DeviceHub


class MCPRouter:
    """Unifica ferramentas MCP da VPS e ferramentas das placas ESP-Mosaico conectadas."""

    def __init__(self, hub: DeviceHub, config_store: ConfigStore) -> None:
        self._hub = hub
        self._config_store = config_store

    def _vps_tools(self) -> list[dict[str, Any]]:
        return [
            {
                "name": "vps.get_time",
                "description": "Retorna data e hora atuais do servidor VPS em ISO-8601.",
                "inputSchema": {"type": "object", "properties": {}},
            },
            {
                "name": "vps.web_fetch",
                "description": "Faz requisição HTTP GET em uma URL pública e retorna o corpo em texto.",
                "inputSchema": {
                    "type": "object",
                    "properties": {
                        "url": {"type": "string", "description": "URL HTTPS/HTTP a consultar"}
                    },
                    "required": ["url"],
                },
            },
            {
                "name": "vps.get_config",
                "description": "Lê a configuração sincronizada atual da VPS/ESP-Mosaico.",
                "inputSchema": {"type": "object", "properties": {}},
            },
        ]

    async def _call_vps_builtin(self, name: str, arguments: dict[str, Any]) -> dict[str, Any]:
        if name == "vps.get_time":
            now = dt.datetime.now(dt.timezone.utc).astimezone().isoformat()
            return {"content": [{"type": "text", "text": now}]}

        if name == "vps.get_config":
            cfg = self._config_store.get().model_dump()
            if cfg.get("llm_api_key"):
                cfg["llm_api_key"] = "***"
            return {"content": [{"type": "text", "text": str(cfg)}]}

        if name == "vps.web_fetch":
            url = str(arguments.get("url", ""))
            async with httpx.AsyncClient(timeout=15.0, follow_redirects=True) as client:
                resp = await client.get(url)
                resp.raise_for_status()
                return {"content": [{"type": "text", "text": resp.text[:4000]}]}

        raise ValueError(f"Tool VPS desconhecida: {name}")

    async def handle_vps_mcp(self, req: dict[str, Any]) -> dict[str, Any]:
        """Atende chamadas MCP vindas da placa ESP-Mosaico (ESP -> VPS)."""
        req_id = req.get("id")
        method = req.get("method", "")
        params = req.get("params", {}) or {}

        try:
            if method == "initialize":
                return {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "result": {
                        "protocolVersion": "2024-11-05",
                        "capabilities": {"tools": {}},
                        "serverInfo": {"name": "esp-mosaico-vps", "version": "1.0.0"},
                    },
                }

            if method == "tools/list":
                return {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "result": {"tools": self._vps_tools()},
                }

            if method == "tools/call":
                name = str(params.get("name", ""))
                arguments = params.get("arguments", {}) or {}
                result = await self._call_vps_builtin(name, arguments)
                return {"jsonrpc": "2.0", "id": req_id, "result": result}

            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "error": {"code": -32601, "message": f"Method not found: {method}"},
            }
        except Exception as exc:
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "error": {"code": -32000, "message": str(exc)},
            }

    async def handle_external_mcp(
        self, req: dict[str, Any], device_id: str | None = None
    ) -> dict[str, Any]:
        """Atende chamadas MCP vindas da IA na VPS (VPS -> ESP-Mosaico + VPS)."""
        req_id = req.get("id")
        method = req.get("method", "")
        params = req.get("params", {}) or {}

        try:
            if method == "initialize":
                return {
                    "jsonrpc": "2.0",
                    "id": req_id,
                    "result": {
                        "protocolVersion": "2024-11-05",
                        "capabilities": {"tools": {}},
                        "serverInfo": {"name": "esp-mosaico-bridge", "version": "1.0.0"},
                    },
                }

            if method == "tools/list":
                tools = list(self._vps_tools())
                dev = self._hub.get_device(device_id)
                if dev is not None:
                    for tool in dev.tools:
                        t_copy = dict(tool)
                        t_copy["name"] = f"mosaico.{tool['name']}"
                        tools.append(t_copy)
                return {"jsonrpc": "2.0", "id": req_id, "result": {"tools": tools}}

            if method == "tools/call":
                name = str(params.get("name", ""))
                arguments = params.get("arguments", {}) or {}
                if name.startswith("mosaico."):
                    device_tool = name[len("mosaico.") :]
                    rpc_resp = await self._hub.call_device_mcp(
                        method="tools/call",
                        params={"name": device_tool, "arguments": arguments},
                        device_id=device_id,
                    )
                    if "error" in rpc_resp:
                        return {"jsonrpc": "2.0", "id": req_id, "error": rpc_resp["error"]}
                    return {"jsonrpc": "2.0", "id": req_id, "result": rpc_resp.get("result", {})}

                result = await self._call_vps_builtin(name, arguments)
                return {"jsonrpc": "2.0", "id": req_id, "result": result}

            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "error": {"code": -32601, "message": f"Method not found: {method}"},
            }
        except Exception as exc:
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "error": {"code": -32000, "message": str(exc)},
            }
