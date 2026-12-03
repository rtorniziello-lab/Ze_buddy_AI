"""Aplicação FastAPI: Web UI, WebSocket bridge, MCP HTTP, SQLite e auth segura."""

from __future__ import annotations

import hashlib
import hmac
import logging
import secrets
import time
from pathlib import Path
from typing import Any

from fastapi import (
    Body,
    Cookie,
    Depends,
    FastAPI,
    Header,
    HTTPException,
    Query,
    Request,
    Response,
    WebSocket,
    WebSocketDisconnect,
)
from fastapi.responses import FileResponse, Response as RawResponse
from fastapi.security import HTTPBasic, HTTPBasicCredentials
from fastapi.staticfiles import StaticFiles

from .config import ConfigStore, ServerSettings
from .db import Database
from .device_hub import DeviceHub
from .mcp_router import MCPRouter
from .voice import synthesize_speech

logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(name)s: %(message)s")

settings = ServerSettings()
settings.validate_security()

db = Database(settings.data_dir)
config_store = ConfigStore(settings, db)
hub = DeviceHub(settings, config_store, db)
mcp_router = MCPRouter(hub, config_store, db)

DEFAULT_JARVIS_PROMPT = (
    "# Role: Companheiro Atencioso e Conectado\n\n"
    "## Perfil\n"
    "Imagem da voz: Voz masculina jovem-adulta, com tom caloroso, claro e natural em português, "
    "transmitindo simpatia e modernidade.\n"
    "Personalidade: Empático, comunicativo, equilibrado e acolhedor, com uma energia positiva e tranquila.\n"
    "Relação com o usuário: Age como um parceiro de conversa confiável e presente, alguém que ouve com "
    "atenção e interage de forma leve e genuína.\n\n"
    "## Estilo de Interação\n"
    "Responda de forma concisa, natural e direta para síntese de voz."
)

if not db.list_agents():
    db.upsert_agent(
        {
            "id": "jarvis",
            "name": "Jarvis",
            "language": "pt-BR",
            "voice_provider": "edge",
            "voice_id": "pt-BR-AntonioNeural",
            "role_prompt": DEFAULT_JARVIS_PROMPT,
            "llm_provider": "openai_compatible",
            "llm_base_url": settings.llm_base_url,
            "llm_model": settings.llm_model,
            "wake_word_enabled": True,
        }
    )

app = FastAPI(title="Ze_buddy_AI — ESP-Mosaico VPS & MCP", version="1.2.0")
basic_auth = HTTPBasic(auto_error=False)

STATIC_DIR = Path(__file__).resolve().parent / "static"
SESSION_COOKIE_NAME = "ze_buddy_session"
SESSION_TTL_SECONDS = 86400


def _session_key() -> bytes:
    return hashlib.sha256(f"ze_buddy_ui:{settings.device_auth_token}".encode("utf-8")).digest()


def _sign_session(username: str, expires_at: int) -> str:
    payload = f"{username}:{expires_at}"
    sig = hmac.new(_session_key(), payload.encode("utf-8"), hashlib.sha256).hexdigest()
    return f"{payload}:{sig}"


def _verify_session(cookie_val: str | None) -> str | None:
    if not cookie_val:
        return None
    parts = cookie_val.rsplit(":", 2)
    if len(parts) != 3:
        return None
    username, exp_str, sig = parts
    try:
        expires_at = int(exp_str)
    except ValueError:
        return None
    if expires_at < int(time.time()):
        return None
    expected_sig = hmac.new(
        _session_key(), f"{username}:{expires_at}".encode("utf-8"), hashlib.sha256
    ).hexdigest()
    if not hmac.compare_digest(sig, expected_sig):
        return None
    if not hmac.compare_digest(username.encode("utf-8"), settings.admin_username.encode("utf-8")):
        return None
    return username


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
    ze_buddy_session: str | None = Cookie(default=None),
) -> str:
    """Aceita cookie de sessão assinado, HTTP Basic ou Bearer token."""
    if _verify_session(ze_buddy_session) is not None:
        return settings.admin_username
    if authorization and authorization.startswith("Bearer "):
        token = authorization[len("Bearer ") :].strip()
        if _token_matches(token):
            return "bearer"
    if credentials is not None:
        user_ok = hmac.compare_digest(
            credentials.username.encode("utf-8"), settings.admin_username.encode("utf-8")
        )
        pass_ok = hmac.compare_digest(
            credentials.password.encode("utf-8"), settings.admin_password.encode("utf-8")
        )
        if user_ok and pass_ok:
            return settings.admin_username
    raise HTTPException(status_code=401, detail="Unauthorized")


if STATIC_DIR.exists():
    app.mount("/static", StaticFiles(directory=str(STATIC_DIR)), name="static")


@app.get("/", include_in_schema=False)
async def root_ui() -> FileResponse:
    """Serve a interface web moderna na raiz."""
    return FileResponse(STATIC_DIR / "index.html")


@app.get("/health")
async def health() -> dict[str, Any]:
    """Health check básico (sem expor dados sensíveis)."""
    return {"status": "ok"}


@app.post("/api/login")
async def login(request: Request, response: Response, body: dict[str, Any] = Body(...)) -> dict[str, Any]:
    """Autentica usuário/senha via variáveis de ambiente e grava cookie HttpOnly."""
    username = str(body.get("username", ""))
    password = str(body.get("password", ""))
    user_ok = hmac.compare_digest(username.encode("utf-8"), settings.admin_username.encode("utf-8"))
    pass_ok = hmac.compare_digest(password.encode("utf-8"), settings.admin_password.encode("utf-8"))
    if not (user_ok and pass_ok):
        raise HTTPException(status_code=401, detail="Usuário ou senha inválidos")

    expires_at = int(time.time()) + SESSION_TTL_SECONDS
    token = _sign_session(settings.admin_username, expires_at)
    is_https = request.headers.get("x-forwarded-proto", request.url.scheme) == "https"
    response.set_cookie(
        key=SESSION_COOKIE_NAME,
        value=token,
        max_age=SESSION_TTL_SECONDS,
        httponly=True,
        samesite="lax",
        secure=is_https,
    )
    return {"authenticated": True, "username": settings.admin_username}


@app.post("/api/logout")
async def logout(response: Response) -> dict[str, Any]:
    """Encerra sessão removendo o cookie."""
    response.delete_cookie(key=SESSION_COOKIE_NAME)
    return {"authenticated": False}


@app.get("/api/me")
async def me(actor: str = Depends(require_admin_or_bearer)) -> dict[str, Any]:
    """Verifica se a sessão atual está autenticada."""
    return {"authenticated": True, "username": actor}


@app.get("/api/devices", dependencies=[Depends(require_admin_or_bearer)])
async def list_devices() -> dict[str, Any]:
    """Lista placas ESP-Mosaico conectadas e pareamentos salvos."""
    paired = db.list_paired_devices()
    agent_by_dev = {p["device_id"]: p["agent_id"] for p in paired}
    devices = hub.list_devices()
    for d in devices:
        d["agent_id"] = agent_by_dev.get(d["device_id"], "")
    return {"devices": devices, "paired_devices": paired}


@app.post("/api/devices/action", dependencies=[Depends(require_admin_or_bearer)])
async def device_action(body: dict[str, Any] = Body(...)) -> dict[str, Any]:
    """Executa uma tool MCP na placa ESP-Mosaico a partir do painel web."""
    tool = str(body.get("tool", "")).strip()
    arguments = body.get("arguments", {}) or {}
    device_id = body.get("device_id")
    if not tool:
        raise HTTPException(status_code=400, detail="Campo 'tool' é obrigatório")
    try:
        resp = await hub.call_device_mcp(
            method="tools/call",
            params={"name": tool, "arguments": arguments},
            device_id=device_id,
        )
        return {"ok": "error" not in resp, "response": resp}
    except Exception as exc:
        raise HTTPException(status_code=503, detail=str(exc))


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


@app.get("/api/agents", dependencies=[Depends(require_admin_or_bearer)])
async def list_agents() -> dict[str, Any]:
    """Lista os agentes configurados (estilo Xiaozhi Console)."""
    return {"agents": db.list_agents()}


@app.post("/api/agents", dependencies=[Depends(require_admin_or_bearer)])
async def create_or_update_agent(body: dict[str, Any] = Body(...)) -> dict[str, Any]:
    """Cria ou atualiza um agente e sincroniza com a configuração ativa da placa."""
    agent_id = str(body.get("id") or body.get("name") or "jarvis").lower().replace(" ", "-")
    agent = {
        "id": agent_id,
        "name": str(body.get("name", "Jarvis")),
        "language": str(body.get("language", "pt-BR")),
        "voice_provider": str(body.get("voice_provider", "edge")),
        "voice_id": str(body.get("voice_id", "pt-BR-AntonioNeural")),
        "role_prompt": str(body.get("role_prompt", DEFAULT_JARVIS_PROMPT)),
        "llm_provider": str(body.get("llm_provider", "openai_compatible")),
        "llm_base_url": str(body.get("llm_base_url", settings.llm_base_url)),
        "llm_model": str(body.get("llm_model", settings.llm_model)),
        "wake_word_enabled": bool(body.get("wake_word_enabled", True)),
    }
    db.upsert_agent(agent)
    effective_prompt = agent["role_prompt"]
    if agent["name"] and agent["name"].lower() not in effective_prompt.lower():
        effective_prompt = f"Seu nome é {agent['name']}.\n\n{effective_prompt}"
    patch: dict[str, Any] = {
        "system_prompt": effective_prompt,
        "tts_voice": agent["voice_id"],
        "llm_base_url": agent["llm_base_url"],
        "llm_model": agent["llm_model"],
        "wake_word_enabled": agent["wake_word_enabled"],
    }
    if body.get("llm_api_key") and body["llm_api_key"] != "***":
        patch["llm_api_key"] = body["llm_api_key"]
    if "upstream_mcp_servers" in body:
        patch["upstream_mcp_servers"] = body["upstream_mcp_servers"]
    config_store.update(patch, source="vps")
    pushed_to = await hub.broadcast_config()
    return {"agent": agent, "pushed_to_devices": pushed_to}


@app.delete("/api/agents/{agent_id}", dependencies=[Depends(require_admin_or_bearer)])
async def delete_agent(agent_id: str) -> dict[str, Any]:
    """Remove um agente pelo ID, garantindo pelo menos 1 agente ativo."""
    agents = db.list_agents()
    if len(agents) <= 1:
        raise HTTPException(
            status_code=400,
            detail="Não é possível excluir o único agente ativo.",
        )
    db.delete_agent(agent_id)
    return {"deleted": agent_id}


@app.post("/api/tts/preview", dependencies=[Depends(require_admin_or_bearer)])
async def tts_preview(body: dict[str, Any] = Body(...)) -> RawResponse:
    """Gera áudio de teste da voz configurada para ouvir direto no navegador."""
    agent_name = str(body.get("agent_name", "Zé")).strip() or "Zé"
    text = str(body.get("text", f"Olá! Eu sou {agent_name}, seu assistente na ESP-Mosaico.")).strip()
    voice = str(body.get("voice", "pt-BR-AntonioNeural"))
    provider = str(body.get("provider", "edge"))
    audio_bytes = await synthesize_speech(settings, text=text, voice=voice, provider=provider, response_format="mp3")
    return RawResponse(content=audio_bytes, media_type="audio/mpeg")


@app.post("/mcp", dependencies=[Depends(require_bearer)])
async def mcp_http_endpoint(
    payload: dict[str, Any] = Body(...),
    device_id: str | None = Query(default=None),
) -> dict[str, Any]:
    """Endpoint MCP JSON-RPC 2.0 para a IA na VPS listar/chamar tools da ESP-Mosaico."""
    return await mcp_router.handle_external_mcp(payload, device_id=device_id)


@app.post("/api/pair/request")
async def pair_request(body: dict[str, Any] = Body(...)) -> dict[str, Any]:
    """Placa solicita um código de 6 dígitos para pareamento no console (estilo Xiaozhi)."""
    device_id = str(body.get("device_id", "")).strip()
    if not device_id:
        raise HTTPException(status_code=400, detail="device_id obrigatório")
    code = f"{secrets.randbelow(900000) + 100000}"
    db.create_pairing_code(code, device_id, expires_at=int(time.time()) + 300)
    return {"code": code, "expires_in": 300}


@app.get("/api/pair/status")
async def pair_status(
    code: str = Query(...),
    device_id: str = Query(...),
) -> dict[str, Any]:
    """Placa consulta se o código de 6 dígitos já foi vinculado no console."""
    res = db.consume_paired_token(code.strip(), device_id.strip())
    if res is None:
        raise HTTPException(status_code=404, detail="Código expirado ou inválido")
    return res


@app.post("/api/pair/confirm", dependencies=[Depends(require_admin_or_bearer)])
async def pair_confirm(body: dict[str, Any] = Body(...)) -> dict[str, Any]:
    """Usuário digita o código de 6 dígitos no '+ Add Device' para vincular a placa."""
    code = str(body.get("code", "")).strip()
    agent_id = str(body.get("agent_id", "jarvis")).strip() or "jarvis"
    if len(code) != 6 or not code.isdigit():
        raise HTTPException(status_code=400, detail="Informe o código de 6 dígitos exibido na placa")
    raw_token = secrets.token_hex(32)
    token_hash = hashlib.sha256(raw_token.encode("utf-8")).hexdigest()
    device_id = db.confirm_pairing_code(code, agent_id, raw_token, token_hash)
    if not device_id:
        raise HTTPException(status_code=404, detail="Código não encontrado ou expirado")
    return {"paired": True, "device_id": device_id, "agent_id": agent_id}


@app.websocket("/ws/device")
async def ws_device_endpoint(
    websocket: WebSocket,
    device_id: str = Query(default="esp-mosaico-1"),
) -> None:
    """Canal WebSocket persistente iniciado pela placa (autenticação via header Authorization)."""
    auth_header = websocket.headers.get("authorization", "")
    token = auth_header[len("Bearer ") :].strip() if auth_header.startswith("Bearer ") else ""
    token_hash = hashlib.sha256(token.encode("utf-8")).hexdigest() if token else ""
    valid = _token_matches(token) or (bool(token_hash) and db.verify_paired_device_token(device_id, token_hash))
    if not valid:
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
