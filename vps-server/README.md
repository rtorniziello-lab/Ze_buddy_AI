# ESP-Mosaico VPS Bridge & MCP Server

Serviço FastAPI + SQLite + Docker para conectar sua placa **ESP-Mosaico** diretamente à sua própria VPS sem depender de servidores de terceiros.

## Recursos
- **Persistência SQLite (WAL):** salva em `/app/data/ze_buddy.db` dispositivos, configurações sincronizadas, histórico de conversas, memórias (`vps.memory_save` / `vps.memory_list`) e logs de auditoria MCP.
- **Segurança *fail-closed* por variáveis de ambiente:**
  - Nenhum segredo, usuário ou senha hardcoded no código.
  - O servidor **recusa iniciar** se `DEVICE_AUTH_TOKEN` (< 24 chars), `ADMIN_USERNAME` ou `ADMIN_PASSWORD` (< 12 chars) não estiverem definidos no `.env`.
  - Comparação de credenciais em tempo constante (`hmac.compare_digest`), sem token em query string e chaves secretas mascaradas em respostas HTTP/MCP.
  - Rotas `/api/*` protegidas por **HTTP Basic** (`ADMIN_USERNAME` / `ADMIN_PASSWORD`) ou **Bearer Token** (`DEVICE_AUTH_TOKEN`).
- **WebSocket persistente (`/ws/device`)**: a placa inicia a conexão via header `Authorization: Bearer ...` (funciona atrás de NAT/Wi-Fi doméstico sem abrir portas).
- **MCP Bidirecional**:
  - **VPS → ESP (`POST /mcp`)**: sua IA/LLM na VPS lista e chama tools da placa (`mosaico.*`).
  - **ESP → VPS (via WebSocket `mcp_request`)**: o agente na placa chama tools MCP da VPS (`vps.*`).

## Como subir com Docker

```bash
cd vps-server
cp .env.example .env
# Gere um token forte e defina ADMIN_USERNAME / ADMIN_PASSWORD no .env:
python -c "import secrets; print(secrets.token_urlsafe(32))"
docker compose up -d --build
```
