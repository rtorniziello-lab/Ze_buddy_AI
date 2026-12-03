# ESP-Mosaico VPS Bridge & MCP Server

Serviço FastAPI + Docker para conectar sua placa **ESP-Mosaico** diretamente à sua própria VPS sem depender de servidores de terceiros.

## Recursos
- **WebSocket persistente (`/ws/device`)**: a placa inicia a conexão (funciona atrás de NAT/Wi-Fi doméstico sem abrir portas).
- **MCP Bidirecional**:
  - **VPS → ESP (`POST /mcp`)**: sua IA/LLM na VPS lista e chama tools da placa (`mosaico.*`: áudio/TTS, tela/UI, sistema/config/OTA, Lua/hardware/IMU/GPIO e câmera).
  - **ESP → VPS (via WebSocket `mcp_request`)**: o agente na placa chama tools MCP da VPS (`vps.*`).
- **Pipeline de Voz**: recebe áudio PCM da placa (`audio_start` / binário / `audio_end`), transcreve via Whisper (`/v1/audio/transcriptions`) e sintetiza resposta via TTS (`/v1/audio/speech`).
- **Sincronização de Config (`/api/config` + `config_sync`)**: modelo *last-write-wins* por versão/timestamp entre NVS da placa e `data/device_config.json`.

## Como subir com Docker

```bash
cd vps-server
cp .env.example .env
# Edite DEVICE_AUTH_TOKEN, LLM_BASE_URL, STT_BASE_URL, TTS_BASE_URL no .env
docker compose up -d --build
```

## Como rodar localmente (sem Docker)

```bash
cd vps-server
pip install -r requirements.txt
uvicorn app.main:app --host 0.0.0.0 --port 8080 --reload
```
